#!/usr/bin/env python3
"""contract_slice.py — 按 Markdown 编号小节切帧契约（只读）。

背景：`docs/frame_contracts/sysmon.md` 已 770 行 / 105 KB，单票被读 13–29 次，其中
`sed -n` 按行号分页 2–15 次/票；行号在每次改契约后即失效。本工具按**编号**切出小节，
用 `§N` 代替行号（契约引用本来就禁止写行号，见 general §11.2）。

用法:
  python3 scripts/contract_slice.py sysmon §2.9            # 切 §2.9 本节（不含子节）
  python3 scripts/contract_slice.py sysmon §2.9 --children # 含全部子节
  python3 scripts/contract_slice.py sysmon '§2.9 时钟偏差域（clock）'  # --outline 原样行
  python3 scripts/contract_slice.py sysmon '2.9 时钟偏差域（clock）'   # 同上（§ 可省略）
  python3 scripts/contract_slice.py md-config 数据结构     # 按标题名切（无编号契约）
  python3 scripts/contract_slice.py dzweb 断线重连后的数据面恢复  # 标题唯一前缀（带动态后缀）
  python3 scripts/contract_slice.py md-config '# 数据结构' # --outline 无编号标题原样行
  python3 scripts/contract_slice.py ticket-closeout §1 §2  # 多节：按顺序拼接单节输出
  python3 scripts/contract_slice.py --list                 # 全部契约的编号标题
  python3 scripts/contract_slice.py --outline sysmon       # 一份契约/文档的节大纲
  python3 scripts/contract_slice.py sysmon --outline       # 同上（值可省略，#480）
  python3 scripts/contract_slice.py --outline ticket-closeout          # docs stem
  python3 scripts/contract_slice.py --outline docs/agents/ticket-closeout.md  # 仓库相对路径
  python3 scripts/contract_slice.py DESIGN --outline       # 仓库根 .md 文档 stem（#1245）
  python3 scripts/contract_slice.py ticket-closeout §1     # docs 目标也能切
  python3 scripts/contract_slice.py --selftest             # 临时目录自测，不碰真实契约

规则:
  - 编号标题形态 `## 7.9` / `### 2.9` / `#### 6.1.1`（2–6 个 `#`，编号 1–4 段数字）
  - 节边界与嵌套按**编号深度**判定，不按 `#` 层数（契约里 `### 3.1` 与 `### 3.1.1`
    常用同一层数；按层数切会把整章后面的节都带进来）
  - 代码围栏（``` / ~~~）里的假标题不算节——围栏里的行不参与标题索引
  - `§N` 参数接受 `2` / `2.5` / `2.9` / `7.9`，前导 `§` 可省略
  - **`--outline` 原样行回灌**（#941）：编号标题行 `§N 标题`（`§` 可省略为 `N 标题`；
    允许首尾空白/前导缩进）取首个 `§?N`（N 为 1–4 段数字）后若紧跟空白+任意标题文本，
    即按编号 N 切节，标题文本不参与匹配；编号查找失败不回退标题匹配（`§999 不存在的标题`
    → exit 1 `unknown section`）。`--outline` 对无编号标题输出的 `# <title>` 原样行
    （可带前导缩进）剥掉行首 `#` 与空白后按标题名匹配；未知标题仍 exit 1 `unknown heading`。
    `§` 显式节号语义不放宽：`§数据结构` / `§x` / `§7.x` / `§4x 标题` / `§1.2.3.4.5`
    仍 exit 2 `invalid section number`；以数字开头但不是「数字+空白+标题」形态的参数
    （如 `3D 渲染`）仍 exit 2
  - **多节参数**（#941）：`<target> §1 §2 [--children]` 一次按顺序切出各节，每个参数可
    独立为节号 / `§N 标题` / `N 标题` / `# 标题` / 裸标题；输出是各单节输出（`section + "\n"`）
    的原样拼接（`multi.stdout == single1.stdout + single2.stdout`），单节输出逐字节不变。
    **全部参数的语法校验先于目标解析**（`ghost §x` → exit 2）；**全有或全无**：任一参数
    未知/重复等 → 按该参数既有口径 exit 1、stdout 为空、stderr 指明失败的参数，不输出
    已切好的前几节。`--outline` / `--list` / `--selftest` 仍拒绝任何位置 section 参数
    （含多个）；缺 section（只给 stem）仍 exit 2 `missing contract stem or section`
  - **按标题名切节**（#480）：`docs/frame_contracts/` 25 份契约里 17 份没有任何编号标题
    （`md-config` / `md-status` / `process` / `shm` …），`§N` 无从下手而 AGENTS 又禁止
    对契约用 `sed -n`。参数直接写标题名（`md-config 数据结构`），编号前缀自动剥除
    （`第九节` 也能命中 `### 2.9 第九节`）；未知标题 exit 1 并列出候选标题。
    匹配优先级（#1261）：归一化后**全等**（含空白折叠全等，大小写敏感）→ 归一化后
    **唯一前缀**（输入是某标题的前缀且只命中一个标题；无编号标题常带括号注释/动态票号
    后缀，按自然标题即可命中，如 `dzweb 断线重连后的数据面恢复`）。多个标题同前缀 →
    exit 1 并列出候选（不猜、不做子串/模糊匹配）。
    **`§` 前缀表示「节号」语义**：`md-config §数据结构` 与 `md-config §7.x` 一样按写错的
    节号报错（exit 2）——不放宽 `§N` 的既有含义，避免把笔误当标题猜。以数字开头的标题
    暂不支持按名切（同样按写错的节号处理）
  - 同号重复（同一编号出现多次，含 `## 2.5` 与 `### 2.5` 跨层级冲突）不静默取第一个：
    切片报错并列出全部行号，`--list` 也标出该编号
  - 未知契约 / 未知节号 exit 1 并给候选；参数或环境错误 exit 2
  - `--contract-dir` 只供 selftest/unittest 驱动临时契约；日常用默认目录
  - **目标寻址**：`stem` 可以是契约 stem、docs 文档 stem、仓库根目录 `.md` 文档 stem
    （`DESIGN.md` / `AGENTS.md` / `GLOSSARY.md` / `README.md` 等）或仓库相对 `.md` 路径。
    解析顺序：契约 stem 命中优先；否则在 `docs/agents/<stem>.md`、`docs/components/<stem>.md`
    与仓库根顶层 `*.md`（`docs_dir.parent`，#1245）里找，多个命中（含 docs 与根同名）→
    exit 1 并列出全部候选；未知 → exit 1 给候选（契约 stem + docs stem + 根文档 stem）。
    含 `/` 或以 `.md` 结尾的目标按**路径**解析（必须是仓库内已存在的 .md 文件）；
    不存在 / 绝对路径 / 目录 → exit 2。`--outline` 与 `--list`、位置 section 参数互斥 (#316 AC3)
  - `--outline [<target>]` 输出与 `--list` 单份块**同一形状**：首行 `<stem> (<相对路径>)`，
    随后缩进的大纲行；编号标题渲染为 `§N <title>`（按编号深度缩进），非编号标题渲染为
    `# <title>`（按 `#` 层数缩进）——无编号契约因此也能定位「按标题名切」的入口。
    值可省略：`<stem> --outline` 等价于 `--outline <stem>`。docs 目录经 `--docs-dir` 覆盖

退出码: 0=命中, 1=未知目标/未知节号/歧义（含候选提示）, 2=参数/环境错误。
"""

from __future__ import annotations

import argparse
import difflib
import re
import sys
import tempfile
from dataclasses import dataclass
from pathlib import Path

REPO_ROOT = Path(__file__).resolve().parents[1]
DEFAULT_CONTRACT_DIR = REPO_ROOT / "docs" / "frame_contracts"
DEFAULT_DOCS_ROOT = REPO_ROOT / "docs"
USAGE = (
    "usage: contract_slice.py <target> <section|title> [<section|title> ...] "
    "[--children] | --list | --outline [<target>] | "
    "--selftest [--contract-dir <path>]"
)

_FENCE_RE = re.compile(r"^\s*(`{3,}|~{3,})")
# 节号文法（1–4 段数字点号）的唯一模式：编号标题 / section 参数 / outline 原样行共用（#941）。
_SECTION_NUMBER_PATTERN = r"\d+(?:\.\d+){0,3}"
_HEADING_RE = re.compile(
    r"^(#{2,6})\s+(" + _SECTION_NUMBER_PATTERN + r")(?:\.)?(?:\s+(.*))?$"
)
# 非编号标题（`### 数据结构`）：`docs/frame_contracts/` 25 份契约里 17 份只有这种形态，
# 按 `§N` 切不了 (#480)。`--outline` 与按标题名切节都走这个正则。
_PLAIN_HEADING_RE = re.compile(r"^(#{2,6})\s+(.+?)\s*#*\s*$")
_SECTION_ARG_RE = re.compile(r"^" + _SECTION_NUMBER_PATTERN + r"$")
# `--outline` 编号标题原样行（`§2.2 领域消息（广播帧，data 键）` / `4 标题`）：
# 首个 `§?N` 后紧跟空白+标题文本即按编号 N 切节，标题文本不参与匹配（#941）。
_OUTLINE_NUMBERED_RE = re.compile(r"^§?\s*(" + _SECTION_NUMBER_PATTERN + r")\s+\S")


@dataclass(frozen=True)
class Heading:
    """一条编号标题：行号 0 起、编号与标题文本。

    不保留 `#` 层数：真实契约里父子节常用同一层数（sysmon 的 `### 3.1` 与 `### 3.1.1`
    都是 `###`），节边界与缩进一律按**编号深度**判定。
    """

    number: str
    line: int
    title: str


class UsageError(Exception):
    """参数错误（exit 2）。"""


class SliceError(Exception):
    """未知契约/未知节号/重复编号/标题前缀歧义（exit 1），消息里已含候选提示。"""


class ContractDirError(Exception):
    """契约目录不存在/不可读（exit 2）：环境前提不满足，不是「某个契约未知」。"""


class UnknownSectionError(SliceError):
    """节号不存在；调用方补候选提示。"""


class DuplicateSectionError(SliceError):
    """同一编号出现多次（含跨层级冲突）；不静默取第一个。"""


class AmbiguousHeadingError(SliceError):
    """标题前缀命中多个标题（歧义）；不猜第一个，列出候选让调用方消歧。"""


class _Parser(argparse.ArgumentParser):
    def error(self, message):
        raise UsageError(message)


def iter_headings(text: str) -> list[Heading]:
    """返回围栏代码块之外的编号标题；围栏里的 `## 2.9` 是内容，不是节。"""
    headings: list[Heading] = []
    for line_no, line, _title, _level in _iter_heading_lines(text):
        heading_match = _HEADING_RE.match(line)
        if heading_match:
            headings.append(
                Heading(
                    number=heading_match.group(2),
                    line=line_no,
                    title=(heading_match.group(3) or "").strip(),
                )
            )
    return headings


def _iter_heading_lines(text: str) -> list[tuple[int, str, str, int]]:
    """围栏外的全部 `##`–`######` 标题：(行号 0 起, 原始行, 标题文本, `#` 层数)。

    标题文本已剥掉前导 `#` 与行尾 `#`；带编号的标题保留编号（`2.9 第九节`）——调用方
    按需再剥。围栏里的假标题不算，与 `iter_headings` 同一判据（只解析一次围栏状态）。
    """
    rows: list[tuple[int, str, str, int]] = []
    fence: tuple[str, int] | None = None
    for line_no, line in enumerate(text.splitlines()):
        fence_match = _FENCE_RE.match(line)
        if fence_match:
            run = fence_match.group(1)
            if fence is None:
                fence = (run[0], len(run))
            elif fence[0] == run[0] and len(run) >= fence[1]:
                fence = None
            continue
        if fence is not None:
            continue
        plain_match = _PLAIN_HEADING_RE.match(line)
        if plain_match:
            rows.append(
                (line_no, line, plain_match.group(2).strip(), len(plain_match.group(1)))
            )
    return rows


def title_of_heading(title: str) -> str:
    """标题的可匹配文本：剥掉编号前缀（`2.9 第九节` → `第九节`，`数据结构` 原样）。"""
    return _HEADING_NUMBER_PREFIX_RE.sub("", title).strip()


_HEADING_NUMBER_PREFIX_RE = re.compile(
    r"^" + _SECTION_NUMBER_PATTERN + r"\.?[\s\u3000]*"
)


def contract_paths(contract_dir: Path) -> dict[str, Path]:
    """契约 stem → 文件路径；README.md 是目录地图，不入契约集。"""
    if not contract_dir.is_dir():
        raise ContractDirError(f"contract directory not found: {contract_dir}")
    return {
        path.stem: path
        for path in sorted(contract_dir.glob("*.md"))
        if path.name != "README.md"
    }


def read_contract(path: Path) -> tuple[str, list[Heading]]:
    text = path.read_text(encoding="utf-8", errors="replace")
    return text, iter_headings(text)


def numbered_sections(path: Path) -> list[Heading]:
    return read_contract(path)[1]


@dataclass(frozen=True)
class Target:
    """一个可切/可列大纲的目标：契约或 docs 文档。"""

    path: Path
    stem: str


def docs_paths(docs_dir: Path) -> dict[str, list[Path]]:
    """docs stem → 路径；同名 stem 可能在 agents 与 components 各有一份（算歧义）。

    `docs_dir` 是 docs 根目录（默认 `docs/`），其下 `agents/` 与 `components/`
    参与目标寻址；目录不存在时返回空表（selftest 夹具可以只造其中一部分）。
    """
    found: dict[str, list[Path]] = {}
    for subdir in ("agents", "components"):
        directory = docs_dir / subdir
        if not directory.is_dir():
            continue
        for path in sorted(directory.glob("*.md")):
            if path.name == "README.md":
                continue
            found.setdefault(path.stem, []).append(path)
    return found


def root_doc_paths(root: Path) -> dict[str, Path]:
    """仓库根目录顶层 `*.md` 文档 stem → 路径（#1245：DESIGN.md / AGENTS.md 等）。

    `root` 是 `docs_dir.parent`（默认仓库根）；只取顶层文件，忽略目录。
    `docs_paths` 排除的是 `docs/` 子目录里的 README 目录地图；根 README.md 是
    项目简介，按 issue 要求纳入目标寻址。
    """
    return {
        path.stem: path
        for path in sorted(root.glob("*.md"))
        if path.is_file()
    }


def _looks_like_path(raw: str) -> bool:
    """含 `/` 或以 `.md` 结尾的目标按路径解析，其余按 stem 解析。"""
    return "/" in raw or raw.endswith(".md")


def _relative(path: Path, root: Path) -> Path | str:
    try:
        return path.relative_to(root)
    except ValueError:
        return path


def _resolve_path_target(raw: str, root: Path) -> Target:
    """仓库相对 `.md` 路径；不存在 / 绝对路径 / 目录 / 非 .md 都是用法错误（exit 2）。"""
    candidate = Path(raw)
    if candidate.is_absolute():
        raise UsageError(f"target must be a repo-relative path, not absolute: {raw}")
    path = root / candidate
    if not path.exists():
        raise UsageError(f"target path not found: {raw}")
    if path.is_dir():
        raise UsageError(f"target is a directory, not a .md file: {raw}")
    if path.suffix != ".md":
        raise UsageError(f"target is not a .md file: {raw}")
    resolved = path.resolve()
    if not resolved.is_relative_to(root.resolve()):
        raise UsageError(f"target escapes the repo: {raw}")
    return Target(path=resolved, stem=resolved.stem)


def unknown_target_message(
    raw: str,
    contracts: dict[str, Path],
    docs: dict[str, list[Path]],
    root_docs: dict[str, Path] | None = None,
) -> str:
    """未知目标的候选提示；候选集合 = 契约 stem + docs stem + 仓库根文档 stem（#1245）。"""
    universe = list(contracts) + list(docs)
    if root_docs:
        universe.extend(stem for stem in root_docs if stem not in universe)
    suggestions = difflib.get_close_matches(raw, universe, n=5, cutoff=0.5)
    hint = ",".join(suggestions) if suggestions else ",".join(universe)
    return f"unknown contract or document | target={raw} candidates={hint}"


def resolve_target(raw: str, contract_dir: Path, docs_dir: Path) -> Target:
    """把 CLI 目标解析成文件路径。

    解析顺序（#316 AC3 / #1245）：含 `/` 或 `.md` 后缀 → 仓库相对路径；否则**契约 stem
    命中优先**，再退到 `docs/agents/<stem>.md`、`docs/components/<stem>.md` 与仓库根
    顶层 `*.md`（`docs_dir.parent`）。同名多命中（含 docs 与根文档同名）报歧义
    （exit 1，SliceError）；完全未知报候选（exit 1）。用法错误是 UsageError（exit 2）。

    仓库根取 `docs_dir.parent`：`--docs-dir` 夹具因此可以把路径目标也锁在临时目录里，
    不让用例有机会写到真实仓库。
    """
    root = docs_dir.parent
    if _looks_like_path(raw):
        return _resolve_path_target(raw, root)
    contracts = contract_paths(contract_dir)
    path = contracts.get(raw)
    if path is not None:
        return Target(path=path, stem=raw)
    docs = docs_paths(docs_dir)
    root_docs = root_doc_paths(root)
    hits = list(docs.get(raw, []))
    root_hit = root_docs.get(raw)
    if root_hit is not None:
        hits.append(root_hit)
    if len(hits) > 1:
        listing = ", ".join(str(_relative(hit, root)) for hit in hits)
        raise SliceError(f"ambiguous target | target={raw} candidates={listing}")
    if hits:
        return Target(path=hits[0], stem=raw)
    raise SliceError(unknown_target_message(raw, contracts, docs, root_docs))


def _depth(number: str) -> int:
    return len(number.split("."))


def _number_indent(number: str) -> int:
    return 2 * (len(number.split(".")) - 1)


def _is_descendant(number: str, parent: str) -> bool:
    """编号语义上的子节：`3.1.1` 属于 `3.1`，`2.10` 不属于 `2.9`。

    节边界只认编号、不认 `#` 层数：真实契约里 `### 3.1.1` 与 `### 3.1` 同为 `###`
    （层数只影响渲染缩进），按层数切会把整章后面所有节都带进来。
    """
    return number.startswith(parent + ".")


def _last_segment(number: str) -> int:
    try:
        return int(number.rsplit(".", 1)[-1])
    except ValueError:
        return 0


def candidates_for_section(headings: list[Heading], number: str) -> str:
    """未知节号时的候选提示；候选只在同一父级语义下比较（顶层按数字邻近代）。"""
    parts = number.split(".")
    parent = ".".join(parts[:-1]) if len(parts) > 1 else None
    top = [heading for heading in headings if _depth(heading.number) == 1]
    if parent is not None:
        siblings = [
            heading
            for heading in headings
            if _depth(heading.number) == len(parts)
            and heading.number.rsplit(".", 1)[0] == parent
        ]
        if siblings:
            ranked = sorted(
                siblings, key=lambda heading: abs(_last_segment(heading.number) - _last_segment(number))
            )
            return "sections under §{}: {}".format(
                parent, " ".join(f"§{heading.number}" for heading in ranked[:8])
            )
        parent_heading = next((heading for heading in headings if heading.number == parent), None)
        hints: list[str] = []
        if parent_heading is not None:
            hints.append(f"§{parent} exists but declares no numbered subsections")
        if top:
            hints.append("top-level sections: " + " ".join(f"§{heading.number}" for heading in top[:12]))
        if hints:
            return "; ".join(hints)
    if top:
        ranked_top = sorted(
            top, key=lambda heading: abs(_last_segment(heading.number) - _last_segment(number))
        )
        return "top-level sections: " + " ".join(f"§{heading.number}" for heading in ranked_top[:12])
    return "contract declares no numbered sections"


def slice_text(
    text: str, headings: list[Heading], number: str, include_children: bool
) -> str:
    """切出 number 对应节；默认到第一个子编号标题为止，`--children` 则含全部子节。

    节边界按**编号**判定（`3.1.1` 是 `3.1` 的子节），不按 `#` 层数——契约里同一父级
    与子级常用同一层数（sysmon 的 `### 3.1` 与 `### 3.1.1` 都是 `###`）。
    """
    matches = [heading for heading in headings if heading.number == number]
    if not matches:
        raise UnknownSectionError(f"unknown section §{number}")
    if len(matches) > 1:
        lines = ", ".join(str(heading.line + 1) for heading in matches)
        raise DuplicateSectionError(
            f"duplicate section §{number} at lines {lines}; numbering is ambiguous"
        )
    target = matches[0]
    index = headings.index(target)
    end = len(text.splitlines())
    for heading in headings[index + 1 :]:
        is_child = _is_descendant(heading.number, target.number)
        if not include_children or not is_child:
            # 本节的内容区在第一个「非子节」标题处结束；默认模式连子节也不含，
            # 所以遇到的第一个标题就结束（叶子节因此不会吞掉后面的整章）。
            end = heading.line
            break
    lines = text.splitlines()[target.line : end]
    while lines and not lines[-1].strip():
        lines.pop()
    return "\n".join(lines)


def render_block(path: Path, stem: str, root: Path, *, include_plain: bool = True) -> list[str]:
    """单份目标的大纲块：首行 `<stem> (<相对路径>)`，随后缩进的大纲行。

    `--list` 的每份契约块与 `--outline` 共用本函数（输出形状不分叉，#316 AC3），但
    **`--list` 传 `include_plain=False`**：它的文档口径是「只列编号标题」，加列非编号标题
    会是本票自引入的漂移（R1 审查 finding 3）。`--outline` 才列两种标题形态。

    两种标题形态（#480）：编号标题 `§N <title>`（缩进反映编号深度），非编号标题
    `# <title>`（缩进按 `#` 层数，**按文档行号顺序与编号标题合并**——不能一律追加到末尾，
    否则混合文档里大纲顺序与文件顺序不一致，R1 审查 finding 5）。
    """
    out = [f"{stem} ({_relative(path, root)})"]
    numbers = numbered_sections(path)
    raw_text = path.read_text(encoding="utf-8", errors="replace")
    plain = [
        (line_no, title, level)
        for line_no, line, title, level in _iter_heading_lines(raw_text)
        if not _HEADING_RE.match(line)
    ]
    if not include_plain:
        plain = []
    if not numbers and not plain:
        out.append("  (no numbered headings)" if not include_plain else "  (no headings at all)")
        return out
    if not numbers and include_plain:
        # 无编号契约（25 份里 17 份）：直说「只能按标题名切」，否则读者会以为工具坏了。
        out.append("  (no numbered headings; address sections by title)")
    duplicates = {
        heading.number
        for heading in numbers
        if sum(1 for other in numbers if other.number == heading.number) > 1
    }
    numbered_lines = [
        (heading.line, f"  {' ' * _number_indent(heading.number)}"
                       f"§{heading.number} {heading.title}"
                       f"{' [duplicate]' if heading.number in duplicates else ''}")
        for heading in numbers
    ]
    plain_lines = [
        (line_no, f"  {'  ' * (level - 2)}# {title}") for line_no, title, level in plain
    ]
    for _line_no, rendered in sorted(numbered_lines + plain_lines, key=lambda item: item[0]):
        out.append(rendered)
    return out


def render_list(contract_dir: Path) -> str:
    """全部契约的编号标题，缩进反映层级；重复编号带行号标记。"""
    paths = contract_paths(contract_dir)
    out: list[str] = []
    for stem, path in paths.items():
        out.extend(render_block(path, stem, REPO_ROOT, include_plain=False))
    return "\n".join(out)


def render_outline(target: Target, root: Path) -> str:
    """单份目标的大纲；与 `--list` 的单份块同一形状。"""
    return "\n".join(render_block(target.path, target.stem, root, include_plain=True))


# `--outline` 的值省略时用这个哨兵：目标改从位置参数 `<stem>` 取（#480——
# `contract_slice.py md-config --outline` 与 `--outline md-config` 都必须工作，
# 前者是实际最常被误写的形态，旧实现直接报 `argument --outline: expected one argument`）。
OUTLINE_FROM_STEM = "\x00outline-from-stem"


def build_parser() -> _Parser:
    parser = _Parser(
        prog="contract_slice.py",
        usage=USAGE,
        add_help=True,
        epilog=(
            "标题名匹配优先级（依次尝试）：全等 → 空白折叠全等 → 唯一前缀"
            "（输入是某标题前缀且只命中一个标题）；多个标题同前缀 exit 1 并列出候选。"
        ),
    )
    parser.add_argument(
        "stem",
        nargs="?",
        help="契约 stem / docs stem / 仓库根 .md stem / 仓库相对 .md 路径",
    )
    parser.add_argument(
        "section",
        nargs="*",
        help=(
            "节号（§2.9 / 2.9）、--outline 原样行（§2.9 标题 / 2.9 标题 / # 标题）"
            "或标题名（数据结构；匹配优先级见帮助末尾）；可给多个，按顺序拼接各节输出；"
            "见 --outline"
        ),
    )
    parser.add_argument("--children", action="store_true", help="含子节（默认只切本节）")
    parser.add_argument("--list", action="store_true", help="列出全部契约的编号标题")
    parser.add_argument(
        "--outline",
        metavar="TARGET",
        nargs="?",
        const=OUTLINE_FROM_STEM,
        help=(
            "列出单个目标的节大纲（契约 stem / docs stem / 仓库根 .md stem / "
            "仓库相对 .md 路径）。"
            "值可省略：`<stem> --outline` 等价于 `--outline <stem>`"
        ),
    )
    parser.add_argument("--selftest", action="store_true", help="临时目录自测，不碰真实契约")
    parser.add_argument(
        "--contract-dir",
        type=Path,
        help="契约目录覆盖（默认 docs/frame_contracts；供 selftest/test 用，不常用于日常）",
    )
    parser.add_argument(
        "--docs-dir",
        type=Path,
        help="docs 根目录覆盖（默认 docs/；其下 agents/ 与 components/ 以及父目录"
             "（仓库根）顶层 *.md 参与目标寻址）",
    )
    return parser


@dataclass(frozen=True)
class SectionRequest:
    """一个 section 位置参数归一化后的结果：按编号（value=N）或按标题名（value=标题）。"""

    raw: str
    by_title: bool
    value: str


def parse_section_arg(raw: str) -> SectionRequest:
    """把单个 section 位置参数归一化成「按编号」或「按标题名」请求（#941）。

    分类顺序：
      1. `# <title>`（`--outline` 无编号标题原样行，可带前导缩进）：剥掉行首 `#` 与空白，
         按标题名匹配。
      2. 裸标题（`_is_title_arg`：无 `§`、非纯数字点号、不以数字开头）：按标题名匹配。
      3. 其余按编号：`2.9` / `§2.9` / `§N 标题` / `N 标题`（见 `normalize_section`）；
         写法错误抛 UsageError（exit 2），**不回退**标题匹配。
    """
    value = raw.strip()
    if value.startswith("#"):
        return SectionRequest(raw=raw, by_title=True, value=value.lstrip("#").strip())
    if _is_title_arg(raw):
        return SectionRequest(raw=raw, by_title=True, value=value)
    return SectionRequest(raw=raw, by_title=False, value=normalize_section(raw))


def _section_arg_note(request: SectionRequest) -> str:
    """多节报错里标明失败的是哪个原始参数；规范写法不加（既有单节消息不变）。"""
    canonical = (f"§{request.value}", request.value)
    if request.raw.strip() in canonical:
        return ""
    return f" argument={request.raw!r}"


def normalize_section(raw: str) -> str:
    value = raw.strip()
    outline_match = _OUTLINE_NUMBERED_RE.match(value)
    if outline_match:
        return outline_match.group(1)
    if value.startswith("§"):
        value = value[1:].strip()
    if not _SECTION_ARG_RE.match(value):
        raise UsageError(f"invalid section number: {raw}")
    return value


def _is_title_arg(raw: str) -> bool:
    """参数是标题名而非节号。

    判据两条同时成立：
      - **没有 `§` 前缀**：`§` 是「节号」的显式标记，`§x` 继续报 invalid section（exit 2）。
        这样 `contract_slice.py md-config §数据结构` 会被当成写错的节号并给出提示，
        而不是静默按标题猜——与既有 `test_exit_codes_separate_unknown_from_usage` 的
        「格式错误必须和未知节号区分开」一致。
      - 不匹配纯数字点号形态（`2.9` 这类仍走编号），且不以数字开头——因此**以数字
        开头的标题（如 `3D 渲染`）目前无法按标题名切**（会被当成写错的节号，exit 2）。
        这是有意的保守取舍：把 `7.x` 这类笔误当标题猜会掩盖真实错误；确需切这类标题时
        先用 `--outline` 确认编号，或改标题措辞。

    `--outline` 原样行不走本判据：编号原样行（`§4 标题` / `4 标题`）由
    `normalize_section` 按编号识别，无编号原样行（`# 标题`）由 `parse_section_arg`
    先剥掉行首 `#` 与空白再按标题处理（#941）。
    """
    value = raw.strip()
    if not value or value.startswith("§"):
        return False
    if _SECTION_ARG_RE.match(value):
        return False
    return not value[0].isdigit()


def slice_by_title(text: str, title: str, include_children: bool) -> str:
    """按**标题文本**切节（#480）：给无编号契约用。

    匹配规则（依次尝试，命中即止）：
      1. 标题文本全等（大小写敏感——契约标题是专有名词，`BrokerEntry` ≠ `brokerentry`）
      2. 忽略空白与全角/半角空格后全等
      3. 归一化后的**唯一前缀**（#1261）：输入是某个标题的前缀且只命中一个标题；命中多个
         标题时报歧义（exit 1 并列出候选），不猜也不做子串/模糊匹配。无编号标题常带括号
         注释（票号/状态/范围），按自然标题即可命中。
    子节边界按 `#` 层数（无编号信息可用）：`--children` 时收到第一个同级或更高级标题为止，
    默认模式收到第一个任何标题为止。
    """
    rows = _iter_heading_lines(text)
    candidate = _normalize_title(title)
    normalized_rows = [
        (line_no, heading_text, level, _normalize_title(heading_text))
        for line_no, _line, heading_text, level in rows
    ]
    hits: list[tuple[int, str, int]] = [
        (line_no, heading_text, level)
        for line_no, heading_text, level, normalized in normalized_rows
        if normalized == candidate
    ]
    if not hits and candidate:
        prefix_matches = [row for row in normalized_rows if row[3].startswith(candidate)]
        if len(prefix_matches) > 1:
            lines = ", ".join(str(row[0] + 1) for row in prefix_matches)
            if len({row[3] for row in prefix_matches}) == 1:
                raise DuplicateSectionError(
                    f"duplicate heading '{title_of_heading(prefix_matches[0][1])}' "
                    f"at lines {lines}; address it by number or rename"
                )
            titles = " | ".join(title_of_heading(row[1]) for row in prefix_matches)
            raise AmbiguousHeadingError(
                f"ambiguous heading prefix '{title}' at lines {lines}: {titles}; "
                "address one by full title or number"
            )
        hits = [(row[0], row[1], row[2]) for row in prefix_matches]
    if not hits:
        return ""
    if len(hits) > 1:
        lines = ", ".join(str(hit[0] + 1) for hit in hits)
        raise DuplicateSectionError(
            f"duplicate heading '{title}' at lines {lines}; address it by number or rename"
        )
    start_line, _heading_text, level = hits[0]
    all_lines = text.splitlines()
    end = len(all_lines)
    for line_no, _line, heading_text, other_level in rows:
        if line_no <= start_line:
            continue
        if include_children:
            if other_level <= level:
                end = line_no
                break
        else:
            end = line_no
            break
    lines = all_lines[start_line:end]
    while lines and not lines[-1].strip():
        lines.pop()
    return "\n".join(lines)


def _normalize_title(value: str) -> str:
    """比较用：剥编号前缀、折叠空白（含全角空格）、去首尾空白。"""
    stripped = title_of_heading(value)
    return re.sub(r"\s+", " ", stripped.replace("\u3000", " ")).strip()


def run(
    argv: list[str],
    contract_dir: Path = DEFAULT_CONTRACT_DIR,
    docs_dir: Path = DEFAULT_DOCS_ROOT,
) -> tuple[int, str, str]:
    """纯函数入口：返回 (exit code, stdout, stderr)，selftest 因此不碰真实契约。"""
    try:
        args = build_parser().parse_args(argv)
    except UsageError as exc:
        return 2, "", f"error: {exc}\n{USAGE}"
    if args.contract_dir is not None:
        contract_dir = args.contract_dir
    if args.docs_dir is not None:
        docs_dir = args.docs_dir
    if args.selftest:
        if args.stem or args.section or args.list or args.outline or args.children:
            return 2, "", f"error: --selftest takes no other arguments\n{USAGE}"
        if args.contract_dir is not None or args.docs_dir is not None:
            # selftest 自带临时契约与 docs 夹具；再给目录覆盖只会让它被静默忽略（#309 审查 N6）。
            return 2, "", f"error: --selftest takes no --contract-dir or --docs-dir\n{USAGE}"
        return selftest()
    if args.outline is not None:
        # `--outline` 取代「`<stem> --list`」（#316 AC3）：它接受一个目标，且与 `--list`
        # 互斥。**值可省略**（#480）：省略时目标取位置参数 `<stem>`，
        # `contract_slice.py md-config --outline` 与 `--outline md-config` 等价——
        # 前者是实际最常被误写的形态（旧实现直接报 `expected one argument`）。
        if args.list:
            return 2, "", f"error: --outline and --list are mutually exclusive\n{USAGE}"
        if args.children:
            return 2, "", f"error: --outline takes no --children\n{USAGE}"
        outline_target = ""
        if args.outline == OUTLINE_FROM_STEM:
            if not args.stem or args.section:
                return 2, "", (
                    "error: --outline without a value needs exactly one positional target\n"
                    + USAGE
                )
            outline_target = args.stem
        else:
            if args.stem or args.section:
                return 2, "", (
                    "error: --outline takes no positional arguments or --children\n" + USAGE
                )
            outline_target = args.outline
        if not outline_target.strip():
            return 2, "", f"error: --outline requires a target\n{USAGE}"
        try:
            target = resolve_target(outline_target, contract_dir, docs_dir)
        except ContractDirError as exc:
            return 2, "", f"error: {exc}"
        except UsageError as exc:
            return 2, "", f"error: {exc}\n{USAGE}"
        except SliceError as exc:
            return 1, "", f"error: {exc}"
        return 0, render_outline(target, docs_dir.parent) + "\n", ""
    if args.list:
        if args.stem or args.section or args.children:
            return 2, "", (
                "error: --list takes no contract stem or section; "
                "use --outline <stem> for one contract's outline\n" + USAGE
            )
        try:
            return 0, render_list(contract_dir) + "\n", ""
        except ContractDirError as exc:
            return 2, "", f"error: {exc}"
    if not args.stem or not args.section:
        return 2, "", f"error: missing contract stem or section\n{USAGE}"

    # 全部 section 参数的形态校验**先于**目标解析：`ghost §x` 是「写法错误」（exit 2），
    # 不能因为契约名恰好也不存在就降级成 exit 1 —— 两者修复动作不同（改参数 vs 改契约名）。
    # 多节（#941）任一参数写法错误同样先 exit 2，且不产生部分输出。
    requests: list[SectionRequest] = []
    for raw in args.section:
        try:
            requests.append(parse_section_arg(raw))
        except UsageError as exc:
            return 2, "", f"error: {exc}\n{USAGE}"

    try:
        target = resolve_target(args.stem, contract_dir, docs_dir)
    except ContractDirError as exc:
        return 2, "", f"error: {exc}"
    except UsageError as exc:
        return 2, "", f"error: {exc}\n{USAGE}"
    except SliceError as exc:
        return 1, "", f"error: {exc}"
    stem = target.stem
    text, headings = read_contract(target.path)

    # 逐个参数切节；任一参数未知/重复 → 按该参数既有口径 exit 1、stdout 为空（全有或全无，
    # 不输出已切好的前几节）。多节输出是各单节输出（`section + "\n"`）的原样拼接：
    # `multi.stdout == single1.stdout + single2.stdout`，单节输出逐字节不变（#941）。
    sections: list[str] = []
    for request in requests:
        # 按标题名切节（#480）：17/25 份契约没有任何编号标题，`§数据结构` 这类参数原先直接
        # 报 `invalid section number`。判据见 _is_title_arg：无 `§` 前缀、不是纯数字点号
        # 形态、不以数字开头 —— `§N` 的语义不被放宽（`§x` 仍是参数错误）。
        # `--outline` 无编号标题原样行（`# 标题`）已在 parse_section_arg 剥掉行首 `#` 与空白。
        # 编号原样行（`§4 标题` / `4 标题`）按编号处理，编号不存在不回退标题匹配（#941）。
        if request.by_title:
            try:
                section = slice_by_title(text, request.value, args.children)
            except SliceError as exc:
                return 1, "", f"error: {exc} | target={stem} section={request.raw!r}"
            if not section:
                hints = title_candidates(text)
                return 1, "", (
                    f"error: unknown heading | target={stem} "
                    f"section={request.raw!r} {hints}"
                )
            sections.append(section)
            continue

        number = request.value
        try:
            section = slice_text(text, headings, number, args.children)
        except UnknownSectionError:
            hints = candidates_for_section(headings, number)
            if not headings:
                # 无编号标题的目标（17/25 份契约即此形态）：先指路「按标题名切」，再**列出候选
                # 标题**——只指路不给候选时，读者还得先去 --outline 再回来（R1 审查 finding 10）。
                hints = (
                    "target declares no numbered headings; address it by title instead "
                    f"({args.stem} <标题名>) or run --outline {args.stem}; "
                    + title_candidates(text)
                )
            return 1, "", (
                f"error: unknown section | target={stem} section=§{number}"
                f"{_section_arg_note(request)} {hints}"
            )
        except SliceError as exc:
            return 1, "", (
                f"error: {exc} | target={stem} section=§{number}"
                f"{_section_arg_note(request)}"
            )
        sections.append(section)
    return 0, "".join(section + "\n" for section in sections), ""


def title_candidates(text: str, limit: int = 12) -> str:
    """按标题名切节失败时列出候选标题（无编号契约唯一可用的导航面）。"""
    titles = [
        title_of_heading(heading_text)
        for _line_no, _line, heading_text, _level in _iter_heading_lines(text)
    ]
    titles = [title for title in titles if title]
    if not titles:
        return "target declares no headings at all"
    return "headings: " + " | ".join(titles[:limit]) + ("" if len(titles) <= limit else " | …")


def selftest() -> tuple[int, str, str]:
    """临时目录构造 mini 契约，覆盖命中/子节/未知/重复/围栏假标题/未知契约。"""
    failures: list[str] = []
    checks = [0]

    def check(name: str, condition: bool, detail: str = "") -> None:
        checks[0] += 1
        if not condition:
            failures.append(f"{name}: {detail}" if detail else name)

    sample = "\n".join(
        [
            "# 帧契约：示例",
            "",
            "## 1. 总览",
            "",
            "overview body",
            "",
            "### 1.1 子节",
            "",
            "child body",
            "",
            "## 2. 主体",
            "",
            "main body",
            "",
            "### 2.5 第五节",
            "",
            "body five",
            "",
            "### 2.9 第九节",
            "",
            "body nine",
            "",
            "#### 2.9.1 九的子节",
            "",
            "body nine one",
            "",
            "### 2.10 第十节",
            "",
            "body ten",
            "",
            "## 3. 末尾",
            "",
            "tail body",
            "",
            "## 4. 领域消息（广播帧，`data` 键）",
            "",
            "domain message body",
            "",
        ]
    )
    duplicate = "\n".join(
        [
            "# 帧契约：重复",
            "",
            "## 2.5 冲突层级",
            "",
            "top body",
            "",
            "### 2.5 重复子节",
            "",
            "child body",
            "",
        ]
    )
    fenced = "\n".join(
        [
            "# 帧契约：围栏",
            "",
            "## 1. 真节",
            "",
            "real body",
            "",
            "```text",
            "## 2.9 假标题",
            "```",
            "",
            "## 3. 后续",
            "",
            "tail body",
            "",
            "~~~~",
            "### 2.9.2 也假",
            "~~~~",
            "",
        ]
    )
    nested = "\n".join(
        [
            "# 帧契约：层级",
            "",
            "## 2.5 顶层的二点五",
            "",
            "top body",
            "",
            "### 2.5.1 子节",
            "",
            "child body",
            "",
            "## 7. 第七节",
            "",
            "seven body",
            "",
        ]
    )
    prefixed = "\n".join(
        [
            "# 动态标题",
            "",
            "## 断线重连后的数据面恢复（ADR 0096，实现票 #1234–#1236）",
            "",
            "reconnect body",
            "",
            "## A. 前端（`apps/webui/frontend`）",
            "",
            "frontend body",
            "",
            "## A. 后端（`apps/webui`）",
            "",
            "backend body",
            "",
            "## 前端",
            "",
            "exact body",
            "",
            "## 前端（旧）",
            "",
            "old body",
            "",
        ]
    )
    with tempfile.TemporaryDirectory(prefix="dz_contract_slice_") as tmp:
        docs_dir = Path(tmp) / "docs"
        contract_dir = docs_dir / "frame_contracts"
        contract_dir.mkdir(parents=True)
        (contract_dir / "sample.md").write_text(sample, encoding="utf-8")
        (contract_dir / "dup.md").write_text(duplicate, encoding="utf-8")
        (contract_dir / "fenced.md").write_text(fenced, encoding="utf-8")
        (contract_dir / "nested.md").write_text(nested, encoding="utf-8")
        (contract_dir / "prefixed.md").write_text(prefixed, encoding="utf-8")

        # docs 夹具（#316 AC3）：临时目录里造 docs/agents 与 docs/components，
        # 不碰真实 docs/；`--docs-dir` 覆盖让 stem/path 寻址走这套夹具。
        guide = "\n".join(
            [
                "# 指南",
                "",
                "## 1. 起点",
                "",
                "start body",
                "",
                "### 1.1 子起点",
                "",
                "sub start body",
                "",
                "## 2. 中段",
                "",
                "middle body",
                "",
                "## 7. 第七节",
                "",
                "seven body",
                "",
            ]
        )
        plain = "\n".join(["# 无编号文档", "", "## 标题没有编号", "", "body", ""])
        rootdoc = "\n".join(["# 根文档", "", "## 1. 根节", "", "root body", ""])
        agents_dir = docs_dir / "agents"
        components_dir = docs_dir / "components"
        agents_dir.mkdir(parents=True)
        components_dir.mkdir(parents=True)
        (agents_dir / "guide.md").write_text(guide, encoding="utf-8")
        (agents_dir / "plain.md").write_text(plain, encoding="utf-8")
        (agents_dir / "shared.md").write_text(guide, encoding="utf-8")
        (components_dir / "shared.md").write_text(guide, encoding="utf-8")
        # #1245：仓库根（docs_dir.parent）顶层 *.md 文档也按 stem 寻址。
        (Path(tmp) / "rootdoc.md").write_text(rootdoc, encoding="utf-8")

        rc, out, err = run(["sample", "§2.9"], contract_dir, docs_dir)
        expected = "### 2.9 第九节\n\nbody nine"
        check("section hit", rc == 0 and out.strip() == expected, f"rc={rc} out={out!r} err={err!r}")

        rc, out, _err = run(["sample", "2.9"], contract_dir, docs_dir)  # § 前缀可省略
        check("section arg without §", rc == 0 and out.strip() == expected, f"rc={rc} out={out!r}")

        rc, out, _err = run(["sample", "§2.9", "--children"], contract_dir, docs_dir)
        expected_children = "### 2.9 第九节\n\nbody nine\n\n#### 2.9.1 九的子节\n\nbody nine one"
        check("children", rc == 0 and out.strip() == expected_children, f"rc={rc} out={out!r}")

        rc, out, _err = run(["sample", "§2"], contract_dir, docs_dir)
        check("top-level stops before subsections", rc == 0 and "main body" in out and "2.5" not in out,
              f"rc={rc} out={out!r}")

        rc, out, _err = run(["nested", "§2.5"], contract_dir, docs_dir)
        check("duplicate parent number vs child is not a conflict",
              rc == 0 and "top body" in out and "child body" not in out, f"rc={rc} out={out!r}")

        rc, out, _err = run(["nested", "§2.5.1"], contract_dir, docs_dir)
        check("third-level number resolves", rc == 0 and "### 2.5.1 子节" in out, f"rc={rc} out={out!r}")

        rc, _out, err = run(["sample", "§2.11"], contract_dir, docs_dir)
        check("unknown subsection lists siblings under its parent", rc == 1
              and "sections under §2: §2.10 §2.9 §2.5" in err, f"rc={rc} err={err!r}")

        rc, _out, err = run(["sample", "§7.9"], contract_dir, docs_dir)
        check("unknown section exits 1 with candidates", rc == 1
              and "top-level sections" in err and "§1" in err, f"rc={rc} err={err!r}")

        rc, _out, err = run(["dup", "§2.5"], contract_dir, docs_dir)
        check("duplicate number is rejected with lines", rc == 1 and "duplicate" in err
              and "lines 3, 7" in err, f"rc={rc} err={err!r}")

        rc, _out, err = run(["fenced", "§2.9"], contract_dir, docs_dir)
        check("fenced fake heading is not a section", rc == 1 and "unknown section" in err,
              f"rc={rc} err={err!r}")

        rc, _out, err = run(["fenced", "§2.9.2"], contract_dir, docs_dir)
        check("tilde-fenced fake heading is not a section", rc == 1 and "unknown section" in err,
              f"rc={rc} err={err!r}")

        rc, out, _err = run(["--list"], contract_dir, docs_dir)
        check("--list shows numbered headings", rc == 0 and "§2.9 第九节" in out
              and "§3 末尾" in out, f"rc={rc} out={out!r}")
        check("--list flags duplicates", rc == 0 and "§2.5 冲突层级 [duplicate]" in out
              and "§2.5 重复子节 [duplicate]" in out, f"out={out!r}")
        check("--list skips fenced fake headings", "假标题" not in out and "也假" not in out,
              f"out={out!r}")

        rc, _out, err = run(["ghost", "§1"], contract_dir, docs_dir)
        check("unknown contract exits 1 with candidates", rc == 1 and "candidates=" in err
              and "sample" in err, f"rc={rc} err={err!r}")

        rc, _out, err = run(["sample"], contract_dir, docs_dir)
        check("missing section exits 2", rc == 2 and "missing contract stem or section" in err,
              f"rc={rc} err={err!r}")

        rc, _out, err = run(["sample", "§7.x"], contract_dir, docs_dir)
        check("invalid section exits 2", rc == 2 and "invalid section number" in err,
              f"rc={rc} err={err!r}")

        rc, _out, err = run(["--list", "sample"], contract_dir, docs_dir)
        check("--list rejects a stem and points at --outline", rc == 2
              and "--outline <stem>" in err, f"rc={rc} err={err!r}")

        rc, _out, err = run([])
        check("no arguments exits 2 with usage", rc == 2 and USAGE in err, f"rc={rc} err={err!r}")

        # ---- #316 AC3: --outline + docs 目标（docs 夹具在临时目录，不碰真实 docs/）----
        rc, out, err = run(["--outline", "sample"], contract_dir, docs_dir)
        check("--outline renders a contract block with titles", rc == 0
              and out.splitlines()[0].startswith("sample (")
              and "§2.9 第九节" in out, f"rc={rc} out={out!r} err={err!r}")

        rc, out, err = run(["--outline", "guide"], contract_dir, docs_dir)
        check("--outline resolves a docs stem", rc == 0
              and out.splitlines()[0].startswith("guide (")
              and "§7 第七节" in out, f"rc={rc} out={out!r} err={err!r}")

        rc, out, err = run(["--outline", "docs/agents/guide.md"], contract_dir, docs_dir)
        check("--outline resolves a repo-relative docs path", rc == 0
              and "guide (docs/agents/guide.md)" in out.splitlines()[0]
              and "§1 起点" in out, f"rc={rc} out={out!r} err={err!r}")

        rc, out, err = run(["docs/agents/guide.md", "§1", "--children"], contract_dir, docs_dir)
        check("docs path target slices by number", rc == 0 and "sub start body" in out,
              f"rc={rc} out={out!r} err={err!r}")

        # ---- #1245: 仓库根顶层 *.md 文档按 stem 寻址 ----
        rc, root_outline, err = run(["--outline", "rootdoc"], contract_dir, docs_dir)
        check("--outline resolves a root doc stem", rc == 0
              and root_outline.splitlines()[0] == "rootdoc (rootdoc.md)"
              and "§1 根节" in root_outline,
              f"rc={rc} out={root_outline!r} err={err!r}")

        rc, root_path_outline, err = run(
            ["--outline", "rootdoc.md"], contract_dir, docs_dir
        )
        check("root doc path target matches stem outline",
              rc == 0 and root_path_outline == root_outline,
              f"rc={rc} out={root_path_outline!r} err={err!r}")

        rc, out, err = run(["rootdoc", "§1"], contract_dir, docs_dir)
        check("root doc stem slices by number", rc == 0 and "root body" in out,
              f"rc={rc} out={out!r} err={err!r}")

        rc, _out, err = run(["--outline", "zzz-not-a-doc"], contract_dir, docs_dir)
        check("unknown target candidates include root doc stems", rc == 1
              and "candidates=" in err and "rootdoc" in err,
              f"rc={rc} err={err!r}")

        rc, out, err = run(["guide", "§1"], contract_dir, docs_dir)
        check("docs stem target slices by number", rc == 0 and "start body" in out
              and "sub start body" not in out, f"rc={rc} out={out!r} err={err!r}")

        rc, out, err = run(["--outline", "plain"], contract_dir, docs_dir)
        check("docs target without numbered headings says so", rc == 0
              and "(no numbered headings; address sections by title)" in out
              and "# 标题没有编号" in out, f"rc={rc} out={out!r} err={err!r}")

        # ---- #480: --outline 值可省略 / 按标题名切节 ----
        rc, out, err = run(["sample", "--outline"], contract_dir, docs_dir)
        check("stem --outline equals --outline stem", rc == 0
              and out.splitlines()[0].startswith("sample (")
              and "§2.9 第九节" in out, f"rc={rc} out={out!r} err={err!r}")

        rc, out, err = run(["--outline"], contract_dir, docs_dir)
        check("bare --outline without target exits 2", rc == 2
              and "exactly one positional target" in err, f"rc={rc} err={err!r}")

        rc, out, err = run(["plain", "标题没有编号"], contract_dir, docs_dir)
        check("title slicing works on a no-number contract", rc == 0
              and "标题没有编号" in out, f"rc={rc} out={out!r} err={err!r}")

        rc, out, err = run(["sample", "第九节"], contract_dir, docs_dir)
        check("title slicing strips the number prefix from the heading",
              rc == 0 and "body nine" in out and "body nine one" not in out,
              f"rc={rc} out={out!r} err={err!r}")

        rc, out, err = run(["sample", "第九节", "--children"], contract_dir, docs_dir)
        check("title slicing honours --children", rc == 0
              and "body nine one" in out and "body ten" not in out,
              f"rc={rc} out={out!r} err={err!r}")

        rc, _out, err = run(["sample", "不存在的标题"], contract_dir, docs_dir)
        check("unknown title exits 1 and lists heading candidates", rc == 1
              and "unknown heading" in err and "第九节" in err, f"rc={rc} err={err!r}")

        rc, _out, err = run(["sample", "§7.x"], contract_dir, docs_dir)
        check("numeric-looking bad section still exits 2 (not treated as a title)",
              rc == 2 and "invalid section number" in err, f"rc={rc} err={err!r}")

        # ---- #1261: 唯一前缀匹配（动态票号/括号后缀标题） ----
        rc, out, err = run(["prefixed", "断线重连后的数据面恢复"], contract_dir, docs_dir)
        check("unique title prefix matches suffixed heading",
              rc == 0 and out.startswith("## 断线重连后的数据面恢复（")
              and "reconnect body" in out, f"rc={rc} out={out!r} err={err!r}")

        rc, out, err = run(["prefixed", "A. 前端"], contract_dir, docs_dir)
        check("title prefix matches heading with parentheses suffix",
              rc == 0 and "frontend body" in out, f"rc={rc} out={out!r} err={err!r}")

        rc, out, err = run(["prefixed", "A."], contract_dir, docs_dir)
        check("ambiguous title prefix exits 1 and lists candidates",
              rc == 1 and out == "" and "ambiguous heading prefix" in err
              and "A. 前端" in err and "A. 后端" in err,
              f"rc={rc} out={out!r} err={err!r}")

        rc, out, err = run(["prefixed", "前端"], contract_dir, docs_dir)
        check("exact title match wins over prefix candidates",
              rc == 0 and out.splitlines()[0] == "## 前端" and "exact body" in out
              and "old body" not in out, f"rc={rc} out={out!r} err={err!r}")

        rc, out, err = run(["prefixed", "数据面恢复"], contract_dir, docs_dir)
        check("substring is not a title prefix match",
              rc == 1 and out == "" and "unknown heading" in err,
              f"rc={rc} out={out!r} err={err!r}")

        rc, _out, err = run(["--outline", "sample", "§1"], contract_dir, docs_dir)
        check("--outline takes no positional arguments or --children", rc == 2
              and "positional" in err, f"rc={rc} err={err!r}")

        rc, _out, err = run(["--outline", "sample", "--children"], contract_dir, docs_dir)
        check("--outline rejects --children", rc == 2 and "--children" in err,
              f"rc={rc} err={err!r}")

        rc, _out, err = run(["--outline", "ghost"], contract_dir, docs_dir)
        check("--outline unknown target exits 1 with candidates", rc == 1
              and "candidates=" in err and "guide" in err, f"rc={rc} err={err!r}")

        rc, _out, err = run(["--outline", "shared"], contract_dir, docs_dir)
        check("ambiguous docs stem lists both candidates", rc == 1
              and "ambiguous" in err and "docs/agents/shared.md" in err
              and "docs/components/shared.md" in err, f"rc={rc} err={err!r}")

        # R1 回归钉子：--list 保持「只列编号标题」形状（文档口径），非编号标题只在 --outline
        rc, out, _err = run(["--list"], contract_dir, docs_dir)
        check("--list keeps the numbered-only shape", "  # " not in out,
              f"out={out!r}")
        check("--list does not announce plain headings", "address sections by title" not in out,
              f"out={out!r}")

        # R1 回归钉子：无编号契约给数字节号时，错误信息必须**带候选标题**
        rc, _out, err = run(["plain", "3"], contract_dir, docs_dir)
        check("number on a no-number contract lists title candidates",
              rc == 1 and "headings:" in err, f"rc={rc} err={err!r}")

        rc, _out, err = run(["--outline", "sample", "--list"], contract_dir, docs_dir)
        check("--outline and --list are mutually exclusive", rc == 2
              and "mutually exclusive" in err, f"rc={rc} err={err!r}")

        rc, _out, err = run(["--outline", "sample", "§1"], contract_dir, docs_dir)
        check("--outline takes no positional arguments", rc == 2
              and "positional" in err, f"rc={rc} err={err!r}")

        rc, _out, err = run(["--outline", "docs/agents/missing.md"], contract_dir, docs_dir)
        check("missing docs path is a usage error", rc == 2 and "not found" in err,
              f"rc={rc} err={err!r}")

        rc, _out, err = run(["docs/agents/missing.md", "§1"], contract_dir, docs_dir)
        check("missing docs path target exits 2", rc == 2 and "not found" in err,
              f"rc={rc} err={err!r}")

        # ---- #941: --outline 原样行回灌 + 多节参数 ----
        rc, out_four, err = run(["sample", "§4"], contract_dir, docs_dir)
        check("§4 fixture slices", rc == 0 and "domain message body" in out_four,
              f"rc={rc} out={out_four!r} err={err!r}")

        rc, out, err = run(["sample", "§4 领域消息（广播帧，`data` 键）"], contract_dir, docs_dir)
        check("outline numbered row slices by number", rc == 0 and out == out_four,
              f"rc={rc} out={out!r} err={err!r}")

        rc, out, err = run(["sample", "4 领域消息（广播帧，`data` 键）"], contract_dir, docs_dir)
        check("outline numbered row without § slices by number", rc == 0 and out == out_four,
              f"rc={rc} out={out!r} err={err!r}")

        rc, out, err = run(["sample", "    §4 领域消息（广播帧，`data` 键）"], contract_dir, docs_dir)
        check("outline numbered row with leading indentation slices by number",
              rc == 0 and out == out_four, f"rc={rc} out={out!r} err={err!r}")

        rc, out, err = run(["sample", "§4 与之无关的标题"], contract_dir, docs_dir)
        check("outline numbered row ignores title text", rc == 0 and out == out_four,
              f"rc={rc} out={out!r} err={err!r}")

        rc, out, err = run(["sample", "§999 不存在"], contract_dir, docs_dir)
        check("unknown numbered outline row exits 1 without title fallback",
              rc == 1 and out == "" and "unknown section" in err and "unknown heading" not in err,
              f"rc={rc} out={out!r} err={err!r}")

        rc, out, err = run(["sample", "§999"], contract_dir, docs_dir)
        check("canonical single-section error keeps legacy message without argument=",
              rc == 1 and out == "" and "section=§999" in err and "argument=" not in err,
              f"rc={rc} out={out!r} err={err!r}")

        for bad_arg in ("§x 标题", "§4x 标题", "§1.2.3.4.5 标题", "3D 渲染", "§数据结构"):
            rc, out, err = run(["sample", bad_arg], contract_dir, docs_dir)
            check(f"invalid section form {bad_arg!r} exits 2",
                  rc == 2 and out == "" and "invalid section number" in err,
                  f"rc={rc} out={out!r} err={err!r}")

        rc, outline_out, _err = run(["--outline", "plain"], contract_dir, docs_dir)
        raw_plain_lines = [
            line for line in outline_out.splitlines() if line.strip() == "# 标题没有编号"
        ]
        check("--outline renders the plain heading as a # raw line",
              rc == 0 and len(raw_plain_lines) == 1, f"out={outline_out!r}")

        rc_title, out_title, _err_title = run(["plain", "标题没有编号"], contract_dir, docs_dir)
        raw_plain_line = raw_plain_lines[0] if raw_plain_lines else "# 标题没有编号"
        rc, out, err = run(["plain", raw_plain_line], contract_dir, docs_dir)
        check("outline # row round-trips by title (with indentation)",
              rc == 0 and rc_title == 0 and out == out_title and "body" in out,
              f"rc={rc} out={out!r} err={err!r}")

        rc, out, err = run(["plain", "# 标题没有编号"], contract_dir, docs_dir)
        check("outline # row without indentation slices by title",
              rc == 0 and out == out_title, f"rc={rc} out={out!r} err={err!r}")

        rc, out, err = run(["plain", "# 不存在的标题"], contract_dir, docs_dir)
        check("unknown # title exits 1 with heading candidates",
              rc == 1 and out == "" and "unknown heading" in err and "标题没有编号" in err,
              f"rc={rc} out={out!r} err={err!r}")

        rc1, out1, _err1 = run(["sample", "§1"], contract_dir, docs_dir)
        rc29, out29, _err29 = run(["sample", "§2.9"], contract_dir, docs_dir)
        rc, out, err = run(["sample", "§1", "§2.9"], contract_dir, docs_dir)
        check("multi-section output concatenates single-section outputs",
              rc == 0 and rc1 == 0 and rc29 == 0 and out == out1 + out29,
              f"rc={rc} out={out!r} err={err!r}")

        rc1c, out1c, _err1c = run(["sample", "§1", "--children"], contract_dir, docs_dir)
        rc29c, out29c, _err29c = run(["sample", "§2.9", "--children"], contract_dir, docs_dir)
        rc, out, err = run(["sample", "§1", "§2.9", "--children"], contract_dir, docs_dir)
        check("multi-section honours --children",
              rc == 0 and rc1c == 0 and rc29c == 0 and out == out1c + out29c
              and "child body" in out and "body nine one" in out,
              f"rc={rc} out={out!r} err={err!r}")

        rc, out, err = run(
            ["sample", "§1", "§4 领域消息（广播帧，`data` 键）", "第九节"],
            contract_dir,
            docs_dir,
        )
        check("multi-section accepts mixed argument forms",
              rc == 0 and out == out1 + out_four + out29,
              f"rc={rc} out={out!r} err={err!r}")

        rc, out, err = run(["sample", "§1", "§999"], contract_dir, docs_dir)
        check("multi-section unknown second section exits 1 with empty stdout",
              rc == 1 and out == "" and "unknown section" in err and "§999" in err,
              f"rc={rc} out={out!r} err={err!r}")

        rc, out, err = run(["sample", "§1", "§999 不存在的标题"], contract_dir, docs_dir)
        check("multi-section failure names the failing argument",
              rc == 1 and out == "" and "unknown section" in err
              and "argument='§999 不存在的标题'" in err,
              f"rc={rc} out={out!r} err={err!r}")

        rc, out, err = run(["sample", "§1", "不存在的标题"], contract_dir, docs_dir)
        check("multi-section unknown second title exits 1 with empty stdout",
              rc == 1 and out == "" and "unknown heading" in err and "不存在的标题" in err,
              f"rc={rc} out={out!r} err={err!r}")

        rc, out, err = run(["ghost", "§x"], contract_dir, docs_dir)
        check("syntax error exits 2 before target resolution",
              rc == 2 and out == "" and "invalid section number" in err,
              f"rc={rc} out={out!r} err={err!r}")

        rc, out, err = run(["ghost", "§1", "§x"], contract_dir, docs_dir)
        check("multi-section syntax error in second arg exits 2 before target resolution",
              rc == 2 and out == "" and "invalid section number" in err,
              f"rc={rc} out={out!r} err={err!r}")

        rc, out, err = run(["--outline", "sample", "§1", "§2"], contract_dir, docs_dir)
        check("--outline rejects multiple positional section args",
              rc == 2 and out == "" and "positional" in err,
              f"rc={rc} out={out!r} err={err!r}")

        rc, out, err = run(["--list", "sample", "§1", "§2"], contract_dir, docs_dir)
        check("--list rejects multiple positional section args",
              rc == 2 and out == "" and "--outline <stem>" in err,
              f"rc={rc} out={out!r} err={err!r}")

        rc, out, err = run(["--selftest", "§1", "§2"], contract_dir, docs_dir)
        check("--selftest rejects multiple positional section args",
              rc == 2 and out == "" and "takes no other arguments" in err,
              f"rc={rc} out={out!r} err={err!r}")

        total = checks[0]
    if failures:
        return 1, "", "\n".join(f"FAIL {detail}" for detail in failures)
    return 0, (
        f"selftest OK: {total} cases "
        "(hit / children / unknown / duplicate / fence / list / outline / "
        "outline-value-optional / title-slicing / title-prefix / outline-row / "
        "multi-section / root-doc)"
    ), ""


def main(argv: list[str] | None = None) -> int:
    rc, out, err = run(sys.argv[1:] if argv is None else argv)
    if out:
        sys.stdout.write(out if out.endswith("\n") else out + "\n")
    if err:
        sys.stderr.write(err if err.endswith("\n") else err + "\n")
    return rc


if __name__ == "__main__":
    sys.exit(main())
